# ivplugin-host

Out-of-process host for [image-plugin-sdk](https://github.com/OpenMediaSource/image-plugin-sdk)
plugins: the client-side runtime that spawns the sandbox, the sandbox executable
itself, and the benchmark that measures the transfer path between them.

This repository contains the *runtime and tooling* only. The plugin contract
(headers) lives in `image-plugin-sdk`; the GPU plugin implementation lives in
`imagegl-plugin`; the application that consumes them is `ImageViewer`.

## Execution model

```text
+-------------------+   frames over stdin/stdout   +----------------+   C ABI   +-------------+
| ImageViewer /     | <--------------------------> | ivplugin-host  | <-------> | plugin.dll  |
| ivplugin-bench    |     (IvpHost / client API)   | (sandbox)      |           | (.so/.dll)  |
+-------------------+                              +----------------+           +-------------+
```

- `imageplugin_runtime` implements `host.h`: it creates the pipes, spawns the
  sandbox, performs the `HELLO` handshake and streams `INVOKE` frames.
- `ivplugin-host` is the sandbox: it loads the plugin library, validates the
  plugin ABI (`ivPluginGetApiV1`) and bridges each `INVOKE` frame to
  `IvpPluginApi::invoke`.
- `ivplugin-bench` drives either the raw `host.h` API or the high-level client,
  so the number it prints is the same path the application takes.

One sandbox process per plugin instance: a crash, hang or memory corruption in a
plugin cannot take the application down with it.

## Layout

```
include/imageplugin_client.h   High-level client: discovery, spawn, op wrappers,
                               shared-arena allocation
include/plugin_format.h        IVP_FORMAT_* helpers for the format-convert op
include/plugin_wire_ext.h      Wire extensions on top of the SDK protocol
                               (streamed outputs, shared arena)
include/ivplugin_log.h         LOGI/LOGE shim: consumer log.h or stderr
runtime/imageplugin_client.cpp High-level client implementation
runtime/imageplugin_host.cpp   host.h implementation: process + pipe plumbing
sandbox/ivplugin_host.cpp      ivplugin-host sandbox executable
bench/ivplugin_bench.cpp       ivplugin-bench executable (EXCLUDE_FROM_ALL)
```

Targets:

| Target | Type | Ships to users | Notes |
|--------|------|----------------|-------|
| `imageplugin_runtime` | static lib | — | Linked by the application and by the bench |
| `ivplugin-host` | executable | yes | Must be deployed next to the application: the client spawns it by file name |
| `ivplugin-bench` | executable | no | Diagnostic, never part of a default build |

## Build

```bash
git submodule update --init --recursive

cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release

# diagnostic tool, not built by default
cmake --build build --config Release --target ivplugin-bench
```

Single-config generators (`MinGW Makefiles`, `Ninja`, `Unix Makefiles`):

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Options:

| Option | Default | Meaning |
|--------|---------|---------|
| `IVPLUGIN_BUILD_SANDBOX` | `ON` | Build `ivplugin-host` |
| `IVPLUGIN_BUILD_BENCH` | `ON` | Declare `ivplugin-bench` (still `EXCLUDE_FROM_ALL`) |
| `IVPLUGIN_SDK_DIR` | `./image-plugin-sdk` | SDK checkout to compile against |

## Consuming from ImageViewer

ImageViewer keeps this repository as a submodule at
`ImageViewApp/plugins/ivplugin-host` and preserves the target names, so its
packaging rules keep referencing `ivplugin-host` unchanged:

```cmake
set(IVPLUGIN_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/plugins/image-plugin-sdk)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/plugins/ivplugin-host
                 ${CMAKE_CURRENT_BINARY_DIR}/ivplugin-host)
target_link_libraries(ImageViewApp PRIVATE imageplugin_runtime)

# plugin lifecycle messages go to app_debug.log instead of stderr
target_compile_definitions(imageplugin_runtime PUBLIC IVPLUGIN_USE_EXTERNAL_LOG)
target_include_directories(imageplugin_runtime PUBLIC ${ImageViewLibDir}/utils)
```

`IVPLUGIN_SDK_DIR` is overridden on purpose: the application already checks the
SDK out, so both trees compile against one header copy instead of two that can
drift apart.

## Wire extensions

`plugin_wire_ext.h` carries the flags that are not in the pinned SDK yet. They
are negotiated, never assumed:

| Flag | Direction | Meaning |
|------|-----------|---------|
| `IVP_BUFFER_FLAG_OMIT_DATA` | host -> sandbox | Output descriptor arrives without its capacity bytes; the sandbox allocates and streams the pixels back |
| `IVP_ACK_FLAG_STREAM_OUTPUTS` | sandbox -> host | Sandbox understands `OMIT_DATA` |
| `IVP_BUFFER_FLAG_SHARED` | host -> sandbox | Pixels live in the shared arena at `desc.offset`; nothing travels on the wire |
| `IVP_ACK_FLAG_SHARED_ARENA` | sandbox -> host | Sandbox can map the arena section |
| `IVP_MSG_ATTACH` | host -> sandbox | Map this section once, before the first `INVOKE` (answered with `PONG`) |

A host that predates a bit simply does not offer it, and a sandbox that predates
one never advertises it, so both sides degrade to the previous transport instead
of breaking. The frame layout itself is unchanged from `process.h`.

## Benchmark

```bash
# default: 1920x1080 -> 4K RGBA8 scale, staging path
./ivplugin-bench --iters 5

# zero-copy: both planes in the shared arena
./ivplugin-bench --iters 4 --arena

# exact path the application takes (high-level client, arena-backed)
./ivplugin-bench --client --iters 5

# plugin-only ops
./ivplugin-bench --client --op deblur --deblur-mode dog
./ivplugin-bench --client --op post --post-denoise median --post-sharpen dog

# format conversion with stride padding
./ivplugin-bench --client --op convert --src-format nv12 --dst-format rgba8
```

Defaults resolve `ivplugin-host` and `plugins/imagegl/imagegl_plugin.dll`
relative to the benchmark executable; `--sandbox` and `--plugin` override them,
as do `IMAGEVIEWER_PLUGIN_SANDBOX` / `IMAGEVIEWER_PLUGIN_DLL` for the client path.

The checksum on every line is a sanity check, not a pixel-exact assertion: an
all-zero or unchanged checksum means the pixels did not survive the round trip.

## Compatibility rules

- Wire structs are fixed-width, `struct_size`-versioned and append-only.
- New behaviour is negotiated through `HELLO_ACK.flags`; never bump
  `IVP_PROTOCOL_VERSION` for an additive change.
- `ivplugin-host` and `imageplugin_runtime` must be built from the same commit —
  they are two halves of one protocol. The application ships the matching
  sandbox binary.
- The sandbox reserves stdin/stdout for protocol bytes. Diagnostics go to stderr.

## License

MIT — see `LICENSE`.