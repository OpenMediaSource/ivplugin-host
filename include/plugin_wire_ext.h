#ifndef IVPLUGIN_WIRE_EXT_H
#define IVPLUGIN_WIRE_EXT_H

// ImageViewer-local extension bits on top of the image-plugin-sdk wire
// protocol (imageplugin/process.h).
//
// Why this is not in the SDK header: image-plugin-sdk is a pinned submodule and
// must not be edited from this repository. The flags below are candidates for
// the next SDK release; until then both ends of the pair (the client in
// runtime/ and the sandbox in sandbox/) are built from this repo and therefore
// always agree. Every extension is negotiated through HELLO_ACK, so a mismatched
// pair degrades to the previous transport instead of breaking.
//
// The wire layout itself is unchanged. A frame is still
//
//     IvpInvokePayload / IvpResultPayload
//     IvpBufferDesc[buffer_count]
//     config bytes
//     buffer bytes at desc.offset
//
// Only *which* descriptors own a byte region - and what desc.offset means - is
// refined.

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// Stage 1: streaming (no staging copies)
// ---------------------------------------------------------------------------

// Output descriptor whose capacity bytes are NOT on the wire.
//
// desc.size is the capacity the sandbox must allocate locally for the plugin.
// The host does not ship a (usually zero-filled) capacity-sized block up the
// pipe, and the sandbox streams the produced pixels back in RESULT instead of
// staging them in a second copy.
#define IVP_BUFFER_FLAG_OMIT_DATA 0x40000000u

// HELLO_ACK.flags bit: the sandbox understands IVP_BUFFER_FLAG_OMIT_DATA.
#define IVP_ACK_FLAG_STREAM_OUTPUTS 0x00000001u

// ---------------------------------------------------------------------------
// Stage 2: shared arena (zero copy)
// ---------------------------------------------------------------------------

// HELLO_ACK.flags bit: the sandbox can map the shared arena and resolve
// IVP_BUFFER_FLAG_SHARED descriptors against it.
#define IVP_ACK_FLAG_SHARED_ARENA 0x00000002u

// Buffer descriptor bit: the pixels live in the shared arena at desc.offset, so
// no bytes accompany this buffer on the wire in either direction. For outputs
// this also implies the OMIT_DATA behaviour.
#define IVP_BUFFER_FLAG_SHARED 0x20000000u

// Host -> sandbox: map this section once, before the first INVOKE. Sent only
// when the sandbox advertised IVP_ACK_FLAG_SHARED_ARENA, so a build that
// predates the arena never sees it. 0x0100 keeps it clear of the SDK's message
// types. Answered with PONG (request_id 0) so the host knows the mapping is
// live before it sends arena offsets.
#define IVP_MSG_ATTACH 0x0100u

typedef struct IvpAttachPayload
{
    uint32_t struct_size;
    uint32_t flags;      // reserved, must be 0
    uint64_t handle;     // section handle value; identical in both processes
    uint64_t size;       // bytes to map
} IvpAttachPayload;

#ifdef __cplusplus
extern "C" {
#endif

// Arena helpers implemented by the host runtime (not part of the pinned SDK).
// They hand out regions of the shared arena to the application so it can write
// pixels exactly where the sandbox will read them. A region stays valid until
// it is released; the arena is only rewound once every region is gone.
typedef struct IvpHost IvpHost;

void* ivp_host_arena_alloc(IvpHost* host, size_t size);
void ivp_host_arena_free(IvpHost* host, void* ptr);

#ifdef __cplusplus
}
#endif

#endif // IVPLUGIN_WIRE_EXT_H
