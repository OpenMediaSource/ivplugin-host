#include "imageplugin_client.h"

#include "imageplugin/configs.h"
#include "imageplugin/host.h"
#include "imageplugin/types.h"
#include "ivplugin_log.h"
#include "plugin_format.h"
#include "plugin_wire_ext.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <unistd.h>
#endif

namespace Application
{
    namespace Plugins
    {
        struct ImagePluginClientState
        {
            bool initialized = false;
            bool available = false;
            uint32_t capabilities = 0;
            IvpHost* host = nullptr;
            std::string error;
            // Identity of the sandbox that is actually running. Kept after a
            // successful Initialize so the Plugin menu can report what is
            // loaded instead of re-querying (and possibly respawning) a host.
            std::string pluginPath;
            std::string sandboxPath;
            std::string pluginName;
            std::string pluginVersion;
            uint32_t protocolVersion = 0;
            uint32_t abiVersion = 0;
            uint32_t childPid = 0;
            std::mutex invokeMutex;
            // Format pairs that already failed in this process, so a batch does
            // not pay a sandbox round trip per file. Guarded separately from
            // invokeMutex so a support query never queues behind a long invoke.
            // 1 = supported, -1 = known failure.
            std::mutex supportMutex;
            std::map<uint64_t, int8_t> convertPairs;
        };

        namespace
        {
#ifdef _WIN32
            const char* kPluginFileName = "imagegl_plugin.dll";
            const char* kSandboxFileName = "ivplugin-host.exe";
#else
            const char* kPluginFileName = "libimagegl_plugin.so";
            const char* kSandboxFileName = "ivplugin-host";
#endif

            // Guards the process-wide plugin registry: the UI snapshots it every
            // frame while workers republish entries after a load or reload.
            std::mutex& RegistryMutex()
            {
                static std::mutex mutex;
                return mutex;
            }

            std::string ExecutableDir()
            {
#ifdef _WIN32
                char buffer[MAX_PATH] = {};
                DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
                std::string path(buffer, length);
#else
                char buffer[4096] = {};
                ssize_t length = readlink("/proc/self/exe", buffer,
                    sizeof(buffer) - 1);
                std::string path = length > 0 ? std::string(buffer, length)
                    : std::string();
#endif
                const size_t slash = path.find_last_of("\\/");
                if (slash == std::string::npos)
                    return ".";
                return path.substr(0, slash);
            }

            bool FileExists(const std::string& path)
            {
                std::ifstream file(path, std::ios::binary);
                return file.good();
            }

            std::string EnvOrEmpty(const char* name)
            {
                const char* value = std::getenv(name);
                return value != nullptr ? std::string(value) : std::string();
            }

            std::string JoinPath(const std::string& a, const std::string& b)
            {
                if (a.empty())
                    return b;
                if (b.empty())
                    return a;
                const char last = a.back();
                if (last == '/' || last == '\\')
                    return a + b;
                return a + "/" + b;
            }

            // Where the plugin is allowed to sit. The release bundle ships
            // plugins/imagegl/, but a hand-copied DLL usually ends up either
            // directly beside the executable or inside a bundle folder that was
            // extracted as-is. Both are searched: the alternative is an
            // accelerator menu that stays greyed out with nothing telling the
            // user which path the host actually looked at.
            void AppendPluginCandidates(const std::string& exeDir,
                std::vector<std::string>& candidates)
            {
                candidates.push_back(
                    JoinPath(JoinPath(exeDir, "plugins/imagegl"), kPluginFileName));
                candidates.push_back(
                    JoinPath(JoinPath(exeDir, "plugins"), kPluginFileName));
                candidates.push_back(JoinPath(exeDir, kPluginFileName));

                // <exe>/<bundle-dir>/plugins/imagegl/imagegl_plugin.dll
                std::error_code ec;
                for (std::filesystem::directory_iterator it(exeDir, ec), end;
                    !ec && it != end; it.increment(ec))
                {
                    std::error_code typeError;
                    if (!it->is_directory(typeError) || typeError)
                        continue;
                    candidates.push_back(JoinPath(
                        JoinPath(it->path().string(), "plugins/imagegl"),
                        kPluginFileName));
                }
            }

            std::string JoinForLog(const std::vector<std::string>& paths)
            {
                if (paths.empty())
                    return "(none)";
                std::string joined;
                for (const std::string& path : paths)
                {
                    if (!joined.empty())
                        joined += ", ";
                    joined += path;
                }
                return joined;
            }

            int ScalePresetIndex(const std::string& preset)
            {
                if (preset == "off") return IVP_SCALE_PRESET_OFF;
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

            bool FillBuffer(IvpHostBuffer& buffer, uint32_t role,
                const void* in, void* out, size_t bytes, int width, int height,
                uint32_t format, size_t stride, int channels = 0)
            {
                if (width <= 0 || height <= 0 || bytes == 0)
                    return false;
                // Formats outside the IVP_FORMAT_* table (raw HDR samples) have
                // no derivable channel count, so callers pass it explicitly.
                if (channels <= 0)
                    channels = IvpChannelsForFormat(format);
                std::memset(&buffer, 0, sizeof(buffer));
                buffer.struct_size = sizeof(buffer);
                buffer.desc.struct_size = sizeof(IvpBufferDesc);
                buffer.desc.role = role;
                buffer.desc.format = format;
                buffer.desc.width = width;
                buffer.desc.height = height;
                buffer.desc.channels = channels;
                buffer.desc.stride = stride;
                buffer.desc.size = static_cast<uint64_t>(bytes);
                buffer.input = role == IVP_ROLE_INPUT ? in : nullptr;
                buffer.output = role == IVP_ROLE_OUTPUT ? out : nullptr;
                return true;
            }

            bool FillRgbaBuffer(IvpHostBuffer& buffer, uint32_t role,
                const unsigned char* data, int width, int height)
            {
                if (width <= 0 || height <= 0)
                    return false;
                const size_t stride = static_cast<size_t>(width) * 4u;
                const size_t bytes = stride * static_cast<size_t>(height);
                return FillBuffer(buffer, role,
                    role == IVP_ROLE_INPUT ? data : nullptr,
                    role == IVP_ROLE_OUTPUT
                        ? const_cast<unsigned char*>(data) : nullptr,
                    bytes, width, height, IVP_FORMAT_RGBA8, stride);
            }

            uint64_t FormatPairKey(uint32_t src, uint32_t dst)
            {
                return (static_cast<uint64_t>(src) << 32) |
                    static_cast<uint64_t>(dst);
            }

            bool Invoke(ImagePluginClientState* state, IvpInvokeCall& call,
                IvpInvokeResult& result, std::string& error)
            {
                if (state == nullptr || state->host == nullptr)
                {
                    error = "image plugin is not available";
                    return false;
                }
                std::lock_guard<std::mutex> lock(state->invokeMutex);
                IvpStatus status = ivp_host_invoke(state->host, &call, &result);
                if (status != IVP_STATUS_OK)
                {
                    // A timeout kills the sandbox and a broken pipe means the
                    // child died; either way this IvpHost can never work again
                    // (shutdownDone is sticky). Drop it so the next Scale /
                    // Restore respawns a fresh sandbox instead of returning
                    // "transport error" until the app restarts.
                    if (status == IVP_STATUS_TIMEOUT ||
                        status == IVP_STATUS_IO_ERROR ||
                        status == IVP_STATUS_PROTOCOL_ERROR)
                    {
                        ivp_host_destroy(state->host);
                        state->host = nullptr;
                        state->available = false;
                        state->initialized = false;
                        state->error = status == IVP_STATUS_TIMEOUT
                            ? "image plugin timed out"
                            : "image plugin sandbox exited";
                    }
                    error = state->error.empty()
                        ? std::string("plugin transport error")
                        : state->error;
                    return false;
                }
                if (result.plugin_status != IVP_STATUS_OK)
                {
                    error = result.error_text[0] != '\0'
                        ? std::string(result.error_text)
                        : std::string("plugin operation failed");
                    return false;
                }
                return true;
            }

            // Shared tail of every op: build the call from the already-filled
            // buffers and hand it to the sandbox. Keeps the four newer ops from
            // repeating the same plumbing.
            bool InvokeOp(ImagePluginClientState* state, uint32_t opcode,
                uint32_t configKind, const void* config, size_t configSize,
                IvpHostBuffer* buffers, uint32_t timeoutMs, std::string& error)
            {
                IvpInvokeCall call{};
                call.struct_size = sizeof(call);
                call.opcode = opcode;
                call.config_kind = configKind;
                call.config_size = configSize;
                call.config = config;
                call.buffer_count = 2;
                call.buffers = buffers;
                call.timeout_ms = timeoutMs;

                IvpInvokeResult result{};
                result.struct_size = sizeof(result);
                return Invoke(state, call, result, error);
            }
        } // namespace

        bool ImagePluginClient::Initialize()
        {
            const bool ok = InitializeImpl();
            // Publish on both outcomes: a failed load has to stay visible in the
            // Plugin menu with its reason, not just disappear.
            PublishInfo();
            return ok;
        }

        void ImagePluginClient::PublishInfo()
        {
            PluginInfo info;
            info.id = "imagegl";
            info.name = state_ != nullptr ? state_->pluginName : std::string();
            info.version =
                state_ != nullptr ? state_->pluginVersion : std::string();
            info.path = state_ != nullptr ? state_->pluginPath : std::string();
            info.sandboxPath =
                state_ != nullptr ? state_->sandboxPath : std::string();
            info.capabilities = state_ != nullptr ? state_->capabilities : 0;
            info.abiVersion = state_ != nullptr ? state_->abiVersion : 0;
            info.protocolVersion =
                state_ != nullptr ? state_->protocolVersion : 0;
            info.childPid = state_ != nullptr ? state_->childPid : 0;
            info.available = state_ != nullptr && state_->available;
            info.error = state_ != nullptr ? state_->error : std::string();
            info.reload = [this]() {
                this->Shutdown();
                this->Initialize();
            };
            GetPluginRegistry().Publish(info);
        }

        bool ImagePluginClient::InitializeImpl()
        {
            if (state_ == nullptr)
                state_ = new ImagePluginClientState();
            if (state_->initialized)
                return state_->available;
            state_->initialized = true;

            const std::string exeDir = ExecutableDir();
            std::string sandbox = EnvOrEmpty("IMAGEVIEWER_PLUGIN_SANDBOX");
            if (sandbox.empty())
                sandbox = JoinPath(exeDir, kSandboxFileName);

            std::string plugin = EnvOrEmpty("IMAGEVIEWER_PLUGIN_DLL");
            std::vector<std::string> candidates;
            if (plugin.empty())
            {
                const std::string dir = EnvOrEmpty("IMAGEVIEWER_PLUGIN_DIR");
                if (!dir.empty())
                {
                    plugin = JoinPath(dir, kPluginFileName);
                    candidates.push_back(plugin);
                }
            }
            if (plugin.empty())
            {
                AppendPluginCandidates(exeDir, candidates);
                for (const std::string& candidate : candidates)
                {
                    if (FileExists(candidate))
                    {
                        plugin = candidate;
                        break;
                    }
                }
            }

            if (plugin.empty() || !FileExists(plugin))
            {
                state_->error = "image plugin not found";
                LOGE("image plugin: %s not found (searched: %s)", kPluginFileName,
                    JoinForLog(candidates).c_str());
                return false;
            }
            if (!FileExists(sandbox))
            {
                state_->error = "ivplugin-host not found";
                LOGE("image plugin: sandbox %s not found", sandbox.c_str());
                return false;
            }

            IvpHostOptions options{};
            options.struct_size = sizeof(options);
            options.helper_executable = sandbox.c_str();
            options.plugin_path = plugin.c_str();
            options.connect_timeout_ms = 5000;
            options.invoke_timeout_ms = 120000;
            options.max_payload_bytes = 0;
            options.flags = 0;

            IvpHost* host = nullptr;
            IvpStatus status = ivp_host_create(&options, &host);
            if (status != IVP_STATUS_OK || host == nullptr)
            {
                state_->error = "failed to start image plugin sandbox";
                LOGE("image plugin: sandbox failed to start (%d) for %s",
                    static_cast<int>(status), plugin.c_str());
                return false;
            }

            IvpHostInfo info{};
            info.struct_size = sizeof(info);
            if (ivp_host_info(host, &info) != IVP_STATUS_OK)
            {
                ivp_host_destroy(host);
                state_->error = "failed to query image plugin";
                LOGE("image plugin: no info block from %s", plugin.c_str());
                return false;
            }

            state_->host = host;
            state_->capabilities = info.capabilities;
            state_->available = true;
            state_->error.clear();
            state_->pluginPath = plugin;
            state_->sandboxPath = sandbox;
            state_->pluginName = info.plugin_name;
            state_->pluginVersion = info.plugin_version;
            state_->protocolVersion = info.protocol_version;
            state_->abiVersion = info.plugin_abi_version;
            state_->childPid = info.child_pid;
            LOGI("image plugin: loaded %s (caps 0x%08x)", plugin.c_str(),
                info.capabilities);
            return true;
        }

        bool ImagePluginClient::Available() const
        {
            return state_ != nullptr && state_->available;
        }

        bool ImagePluginClient::HasOp(uint32_t opcode) const
        {
            if (!Available() || opcode == 0 || opcode > 31)
                return false;
            return (state_->capabilities & (1u << (opcode - 1))) != 0;
        }

        uint32_t ImagePluginClient::Capabilities() const
        {
            return state_ != nullptr ? state_->capabilities : 0;
        }

        const std::string& ImagePluginClient::LastError() const
        {
            static const std::string kEmpty;
            return state_ != nullptr ? state_->error : kEmpty;
        }

        bool ImagePluginClient::Scale(const unsigned char* rgba, int width,
            int height, unsigned char* out, int dstWidth, int dstHeight,
            const ScaleParams& params, std::string& error)
        {
            if (!Initialize() || !HasOp(IVP_OP_SCALE))
            {
                error = LastError().empty() ? "scale plugin unavailable"
                    : LastError();
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }

            IvpScaleConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.preset = ScalePresetIndex(params.preset);
            config.backend = IVP_BACKEND_AUTO;
            config.allow_approximate = params.allowApproximate ? 1 : 0;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, dstWidth,
                    dstHeight))
            {
                error = "invalid dimensions";
                return false;
            }

            return InvokeOp(state_, IVP_OP_SCALE, IVP_CONFIG_SCALE, &config,
                sizeof(config), buffers, 0, error);
        }

        bool ImagePluginClient::Restore(const unsigned char* rgba, int width,
            int height, unsigned char* out, int mode, std::string& error)
        {
            if (!Initialize() || !HasOp(IVP_OP_RESTORE))
            {
                error = LastError().empty() ? "restore plugin unavailable"
                    : LastError();
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }

            IvpRestoreConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.mode = mode;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = 0;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }

            return InvokeOp(state_, IVP_OP_RESTORE, IVP_CONFIG_RESTORE, &config,
                sizeof(config), buffers, 0, error);
        }

        bool ImagePluginClient::Denoise(const unsigned char* rgba, int width,
            int height, unsigned char* out, const DenoiseParams& params,
            std::string& error)
        {
            if (!Initialize() || !HasOp(IVP_OP_DENOISE))
            {
                error = LastError().empty() ? "denoise plugin unavailable"
                    : LastError();
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }

            IvpDenoiseConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.mode = params.mode;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, IVP_OP_DENOISE, IVP_CONFIG_DENOISE, &config,
                sizeof(config), buffers, 10000, error);
        }

        bool ImagePluginClient::Deblur(const unsigned char* rgba, int width,
            int height, unsigned char* out, const DeblurParams& params,
            std::string& error)
        {
            if (!Initialize() || !HasOp(IVP_OP_DEBLUR))
            {
                error = LastError().empty() ? "deblur plugin unavailable"
                    : LastError();
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }

            IvpDeblurConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.mode = params.mode;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }
            // Anime4K deblur is a multi-pass shader chain, so it gets the same
            // budget as denoise rather than the 120s host default.
            return InvokeOp(state_, IVP_OP_DEBLUR, IVP_CONFIG_DEBLUR, &config,
                sizeof(config), buffers, 10000, error);
        }

        bool ImagePluginClient::Postprocess(const unsigned char* rgba, int width,
            int height, unsigned char* out, const PostprocessParams& params,
            std::string& error)
        {
            if (!Initialize() || !HasOp(IVP_OP_POSTPROCESS))
            {
                error = LastError().empty() ? "postprocess plugin unavailable"
                    : LastError();
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (params.denoise == IVP_DENOISE_OFF &&
                params.sharpen == IVP_SHARPEN_OFF &&
                params.process == IVP_PROCESS_OFF)
            {
                error = "postprocess has no stage selected";
                return false;
            }

            IvpVideoPostConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.denoise = params.denoise;
            config.sharpen = params.sharpen;
            config.process = params.process;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, IVP_OP_POSTPROCESS, IVP_CONFIG_POSTPROCESS,
                &config, sizeof(config), buffers, 10000, error);
        }

        bool ImagePluginClient::Watermark(const unsigned char* rgba, int width,
            int height, unsigned char* out, const WatermarkParams& params,
            std::string& error)
        {
            if (!Initialize() || !HasOp(IVP_OP_WATERMARK))
            {
                error = LastError().empty() ? "watermark plugin unavailable"
                    : LastError();
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (params.text.size() >= IVP_WATERMARK_TEXT_MAX)
            {
                error = "watermark text is too long";
                return false;
            }

            IvpWatermarkConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.font_pixel_height = params.fontPixelHeight;
            config.tile = params.tile ? 1 : 0;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;
            config.color[0] = params.color[0];
            config.color[1] = params.color[1];
            config.color[2] = params.color[2];
            config.opacity = params.opacity;
            config.center_x = params.centerX;
            config.center_y = params.centerY;
            config.height = params.height;
            config.rotation_degrees = params.rotationDegrees;
            config.tile_spacing = params.tileSpacing;
            std::memcpy(config.text, params.text.c_str(),
                params.text.size() + 1);

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, IVP_OP_WATERMARK, IVP_CONFIG_WATERMARK,
                &config, sizeof(config), buffers, 10000, error);
        }

        bool ImagePluginClient::Sdr2Hdr(const unsigned char* rgba, int width,
            int height, unsigned char* rgb10, size_t rgb10Bytes,
            const Sdr2HdrParams& params, std::string& error)
        {
            if (!Initialize() || !HasOp(IVP_OP_SDR2HDR))
            {
                error = LastError().empty() ? "sdr2hdr plugin unavailable"
                    : LastError();
                return false;
            }
            if (rgba == nullptr || rgb10 == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (width <= 0 || height <= 0)
            {
                error = "invalid dimensions";
                return false;
            }

            // The plugin writes 3 x uint16 per pixel and never looks at the
            // output descriptor, so the capacity check has to happen here.
            const size_t need = static_cast<size_t>(width) *
                static_cast<size_t>(height) * 6u;
            if (rgb10Bytes < need)
            {
                error = "output buffer too small";
                return false;
            }

            IvpSdr2HdrConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.sdr_white_nits = params.sdrWhiteNits;
            config.diffuse_white_nits = params.diffuseWhiteNits;
            config.peak_nits = params.peakNits;
            config.highlight_knee = params.highlightKnee;
            config.highlight_gamma = params.highlightGamma;

            const size_t srcStride = static_cast<size_t>(width) * 4u;
            const size_t srcBytes = srcStride * static_cast<size_t>(height);
            IvpHostBuffer buffers[2];
            // Input: RGBA8 (tight rows). Output: no IVP_FORMAT_* value matches
            // packed RGB10 as this op writes it, so the descriptor stays
            // UNKNOWN and the plugin's stride guard skips it.
            if (!FillBuffer(buffers[0], IVP_ROLE_INPUT, rgba, nullptr, srcBytes,
                    width, height, IVP_FORMAT_RGBA8, srcStride) ||
                !FillBuffer(buffers[1], IVP_ROLE_OUTPUT, nullptr, rgb10, need,
                    width, height, IVP_FORMAT_UNKNOWN, 0, 3))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, IVP_OP_SDR2HDR, IVP_CONFIG_SDR2HDR, &config,
                sizeof(config), buffers, 10000, error);
        }

        bool ImagePluginClient::Hdr2Sdr(const void* src, size_t srcBytes,
            int width, int height, const Hdr2SdrParams& params,
            unsigned char* dst, size_t dstBytes, std::string& error)
        {
            if (!Initialize() || !HasOp(IVP_OP_HDR2SDR))
            {
                error = LastError().empty() ? "hdr2sdr plugin unavailable"
                    : LastError();
                return false;
            }
            if (src == nullptr || dst == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (width <= 0 || height <= 0)
            {
                error = "invalid dimensions";
                return false;
            }
            if (params.srcChannels != 3 && params.srcChannels != 4)
            {
                error = "unsupported source channel count";
                return false;
            }

            const bool radiance =
                params.variant == IVP_HDR2SDR_VARIANT_RADIANCE;
            const int dstChannels = params.dstChannels == 3 ? 3 : 4;
            const size_t elemBytes = radiance ? sizeof(float)
                : sizeof(uint16_t);
            const size_t tightStride = static_cast<size_t>(width) *
                static_cast<size_t>(params.srcChannels) * elemBytes;
            // The Radiance entry point has no stride argument, so its buffer
            // must be compact and the descriptor must say "tight" (0).
            const size_t srcStride = radiance ? 0
                : (params.srcStride > 0
                    ? static_cast<size_t>(params.srcStride) : tightStride);
            const size_t srcNeed = (radiance ? tightStride : srcStride) *
                static_cast<size_t>(height);
            if (srcBytes < srcNeed)
            {
                error = "source buffer too small";
                return false;
            }
            const size_t dstStride = static_cast<size_t>(width) *
                static_cast<size_t>(dstChannels);
            if (dstBytes < dstStride * static_cast<size_t>(height))
            {
                error = "output buffer too small";
                return false;
            }

            IvpHdr2SdrConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.op = params.op;
            config.variant = params.variant;
            config.transfer = params.transfer;
            config.bits_per_channel = params.bitsPerChannel;
            config.bt2020_primaries = params.bt2020Primaries ? 1 : 0;
            config.dst_channels = dstChannels;
            config.target_nits = params.targetNits > 1.0f
                ? params.targetNits : 1.0f;
            config.source_peak_nits = params.sourcePeakNits > 0.0f
                ? params.sourcePeakNits : 0.0f;
            config.exposure = params.exposure;

            IvpHostBuffer buffers[2];
            if (!FillBuffer(buffers[0], IVP_ROLE_INPUT, src, nullptr, srcBytes,
                    width, height, IVP_FORMAT_UNKNOWN, srcStride,
                    params.srcChannels) ||
                !FillBuffer(buffers[1], IVP_ROLE_OUTPUT, nullptr, dst, dstBytes,
                    width, height,
                    dstChannels == 3 ? IVP_FORMAT_RGB8 : IVP_FORMAT_RGBA8,
                    dstStride, dstChannels))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, IVP_OP_HDR2SDR, IVP_CONFIG_HDR2SDR, &config,
                sizeof(config), buffers, 10000, error);
        }

        bool ImagePluginClient::FormatConvert(const unsigned char* src,
            size_t srcBytes, int width, int height, uint32_t srcFormat,
            unsigned char* dst, size_t dstBytes, uint32_t dstFormat,
            std::string& error, uint32_t timeoutMs)
        {
            if (!Initialize() || !HasOp(IVP_OP_FORMAT_CONVERT))
            {
                error = LastError().empty()
                    ? "format convert plugin unavailable" : LastError();
                return false;
            }
            if (src == nullptr || dst == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (!IvpFormatDimOk(srcFormat, dstFormat, width, height))
            {
                error = "unsupported dimensions for this format";
                return false;
            }

            IvpFormatConvertConfig config{};
            config.struct_size = sizeof(config);
            config.src_format = static_cast<int32_t>(srcFormat);
            config.dst_format = static_cast<int32_t>(dstFormat);
            config.width = width;
            config.height = height;

            // Tight rows only: the plugin rejects a padded planar source and
            // callers hand in exactly-sized buffers.
            IvpHostBuffer buffers[2];
            if (!FillBuffer(buffers[0], IVP_ROLE_INPUT, src, nullptr, srcBytes,
                    width, height, srcFormat, 0) ||
                !FillBuffer(buffers[1], IVP_ROLE_OUTPUT, nullptr, dst, dstBytes,
                    width, height, dstFormat, 0))
            {
                error = "invalid buffer size";
                return false;
            }

            IvpInvokeCall call{};
            call.struct_size = sizeof(call);
            call.opcode = IVP_OP_FORMAT_CONVERT;
            call.config_kind = IVP_CONFIG_FORMAT_CONVERT;
            call.config_size = sizeof(config);
            call.config = &config;
            call.buffer_count = 2;
            call.buffers = buffers;
            call.timeout_ms = timeoutMs;

            IvpInvokeResult result{};
            result.struct_size = sizeof(result);
            if (!Invoke(state_, call, result, error))
            {
                // The plugin rejected this pair: it will keep rejecting it
                // until the sandbox respawns, so remember it. When the failure
                // was transport-level Invoke already dropped the host and
                // state_->host == nullptr, and no cache is written.
                if (state_ != nullptr && state_->host != nullptr)
                {
                    std::lock_guard<std::mutex> lock(state_->supportMutex);
                    state_->convertPairs[FormatPairKey(srcFormat, dstFormat)] = -1;
                }
                return false;
            }
            if (state_ != nullptr)
            {
                std::lock_guard<std::mutex> lock(state_->supportMutex);
                state_->convertPairs[FormatPairKey(srcFormat, dstFormat)] = 1;
            }
            return true;
        }

        bool ImagePluginClient::FormatConvertSupport(uint32_t srcFormat,
            uint32_t dstFormat, std::string* reason)
        {
            if (!IvpFormatConvertSupported(srcFormat, dstFormat))
            {
                if (reason != nullptr)
                    *reason = "format pair has no conversion shader";
                return false;
            }
            if (!Initialize() || !HasOp(IVP_OP_FORMAT_CONVERT))
            {
                if (reason != nullptr)
                    *reason = LastError().empty()
                        ? "format convert plugin unavailable" : LastError();
                return false;
            }
            if (state_ != nullptr)
            {
                std::lock_guard<std::mutex> lock(state_->supportMutex);
                std::map<uint64_t, int8_t>::const_iterator it =
                    state_->convertPairs.find(
                        FormatPairKey(srcFormat, dstFormat));
                if (it != state_->convertPairs.end() && it->second < 0)
                {
                    if (reason != nullptr)
                        *reason = "format pair failed earlier in this session";
                    return false;
                }
            }
            return true;
        }

        void ImagePluginClient::ResetScale() {}
        void ImagePluginClient::ResetRestore() {}

        unsigned char* ImagePluginClient::AllocateArena(size_t bytes)
        {
            if (!Initialize() || state_->host == nullptr || bytes == 0)
                return nullptr;
            return static_cast<unsigned char*>(
                ivp_host_arena_alloc(state_->host, bytes));
        }

        void ImagePluginClient::ReleaseArena(unsigned char* ptr)
        {
            if (state_ == nullptr || state_->host == nullptr || ptr == nullptr)
                return;
            ivp_host_arena_free(state_->host, ptr);
        }

        void ImagePluginClient::CancelCurrent()
        {
            if (state_ != nullptr && state_->host != nullptr)
                ivp_host_cancel_current(state_->host);
        }

        void ImagePluginClient::Shutdown()
        {
            if (state_ == nullptr)
                return;
            if (state_->host != nullptr)
            {
                ivp_host_shutdown(state_->host);
                ivp_host_destroy(state_->host);
                state_->host = nullptr;
            }
            state_->available = false;
            state_->capabilities = 0;
            state_->initialized = false;
            PublishInfo();
        }

        void PluginRegistry::Publish(const PluginInfo& info)
        {
            // One process-wide lock for both accessors: the UI copies the list
            // while workers republish their entry after a load or reload.
            std::lock_guard<std::mutex> lock(RegistryMutex());
            for (PluginInfo& entry : entries_)
            {
                if (entry.id == info.id)
                {
                    entry = info;
                    return;
                }
            }
            entries_.push_back(info);
        }

        std::vector<PluginInfo> PluginRegistry::Snapshot() const
        {
            std::lock_guard<std::mutex> lock(RegistryMutex());
            return entries_;
        }

        PluginRegistry& GetPluginRegistry()
        {
            static PluginRegistry registry;
            return registry;
        }

        ImagePluginClient& GetImagePluginClient()
        {
            static ImagePluginClient client;
            return client;
        }

    } // namespace Plugins
} // namespace Application
