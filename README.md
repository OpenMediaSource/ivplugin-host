# ivplugin-host

Sandbox process for [image-plugin-sdk](https://github.com/OpenMediaSource/image-plugin-sdk)
plugins, plus the benchmark that measures the transfer path into it.

The plugin contract (headers) lives in `image-plugin-sdk`; the application-side
half of the protocol — `ImagePluginClient` and the `host.h` implementation —
lives in the public [ivplugin-client](https://github.com/OpenMediaSource/ivplugin-client)
repository; the GPU plugin implementation lives in `imagegl-plugin`.

## Execution model

```text
+------------------+   frames over stdin/stdout   +----------------+   C ABI   +-------------+
| application      | <--------------------------> | ivplugin-host  | <-------> | plugin.dll  |
| (ivplugin-client)|                              | (this repo)    |           | (.so/.dll)  |
+------------------+                              +----------------+           +-------------+
```

`ivplugin-host` loads the plugin library, validates the plugin ABI
(`ivPluginGetApiV1`), performs the `HELLO` handshake and bridges each `INVOKE`
frame to `IvpPluginApi::invoke`. It is generic: it does not know any opcode
semantics, so a different plugin DLL needs no change here.

One sandbox process per plugin instance: a crash, hang or memory corruption in a
plugin cannot take the application down with it.

## Layout

```
sandbox/ivplugin_host.cpp      ivplugin-host executable
bench/ivplugin_bench.cpp       ivplugin-bench executable (EXCLUDE_FROM_ALL)
image-plugin-sdk/              submodule: wire protocol + plugin ABI + host API
third_party/ivplugin-client/   submodule: plugin_wire_ext.h and the client library
```

`plugin_wire_ext.h` is owned by `ivplugin-client` and included from there, so the
sandbox and the client share exactly one definition of every extension bit.

Targets:

| Target | Type | Ships to users | Notes |
|--------|------|----------------|-------|
| `ivplugin-host` | executable | yes | Deployed next to the application: the client spawns it by file name |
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
| `IVPLUGIN_CLIENT_DIR` | `./third_party/ivplugin-client` | Client checkout: wire extensions + bench dependency |

## Consuming from an application

The application keeps this repository as a submodule, preserves the target
names, and points both paths at its own checkouts so no submodule is cloned
twice:

```cmake
set(IVPLUGIN_SDK_DIR    ${CMAKE_CURRENT_SOURCE_DIR}/plugins/image-plugin-sdk)
set(IVPLUGIN_CLIENT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/plugins/ivplugin-client)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/plugins/ivplugin-host
                 ${CMAKE_CURRENT_BINARY_DIR}/ivplugin-host)
```

## Wire extensions

`plugin_wire_ext.h` (from ivplugin-client) carries flags that are not in the
pinned SDK yet. They are negotiated, never assumed:

| Flag | Direction | Meaning |
|------|-----------|---------|
| `IVP_BUFFER_FLAG_OMIT_DATA` | client -> sandbox | Output descriptor arrives without its capacity bytes; the sandbox allocates and streams the pixels back |
| `IVP_ACK_FLAG_STREAM_OUTPUTS` | sandbox -> client | Sandbox understands `OMIT_DATA` |
| `IVP_BUFFER_FLAG_SHARED` | client -> sandbox | Pixels live in the shared arena at `desc.offset`; nothing travels on the wire |
| `IVP_ACK_FLAG_SHARED_ARENA` | sandbox -> client | Sandbox can map the arena section |
| `IVP_MSG_ATTACH` | client -> sandbox | Map this section once, before the first `INVOKE` (answered with `PONG`) |

A client that predates a bit never offers it, and a sandbox that predates one
never advertises it, so both sides degrade to the previous transport instead of
breaking. The frame layout itself is unchanged from `process.h`.

## Benchmark

```bash
# default: 1920x1080 -> 4K RGBA8 scale, staging path
./ivplugin-bench --iters 5

# zero-copy: both planes in the shared arena
./ivplugin-bench --iters 4 --arena

# exact path an application takes (client API, arena-backed)
./ivplugin-bench --client --iters 5

# plugin-only ops
./ivplugin-bench --client --op deblur --deblur-mode dog
./ivplugin-bench --client --op post --post-denoise median --post-sharpen dog
```

Defaults resolve `ivplugin-host` and `plugins/imagegl/imagegl_plugin.dll`
relative to the benchmark executable; `--sandbox` and `--plugin` override them,
as do `IMAGEVIEWER_PLUGIN_SANDBOX` / `IMAGEVIEWER_PLUGIN_DLL` for the client path.

The checksum on every line is a sanity check, not a pixel-exact assertion: an
all-zero or unchanged checksum means the pixels did not survive the round trip.

## Compatibility rules

- This sandbox and `ivplugin-client` are two halves of one protocol; they are
  developed together and an application ships a matching pair.
- New behaviour is negotiated through `HELLO_ACK.flags`; never bump
  `IVP_PROTOCOL_VERSION` for an additive change.
- Wire structs are fixed-width, `struct_size`-versioned and append-only.
- The sandbox reserves stdin/stdout for protocol bytes. Diagnostics go to stderr.

## License

MIT — see `LICENSE`.