#ifndef IVPLUGIN_LOG_H
#define IVPLUGIN_LOG_H

// Logging hook for the runtime library.
//
// The runtime is consumed from two very different builds: ImageViewer, which
// owns log.h (file sink, level filtering, PerfStat markers - so the plugin
// lifecycle ends up in app_debug.log), and a standalone build of this repo,
// where ImageViewLib is not checked out at all.
//
// IVPLUGIN_USE_EXTERNAL_LOG forwards LOGI/LOGE to the consumer's log.h. Without
// it the shim writes to stderr, so a bench run still explains why a sandbox
// failed to start instead of silently returning false.

#ifdef IVPLUGIN_USE_EXTERNAL_LOG
#  include "log.h"
#else
#  include <cstdio>

#  ifndef LOGI
#    define LOGI(...)                                          \
        do {                                                   \
            std::fprintf(stderr, "[imageplugin] ");            \
            std::fprintf(stderr, __VA_ARGS__);                 \
            std::fputc('\n', stderr);                          \
        } while (0)
#  endif

#  ifndef LOGE
#    define LOGE(...)                                          \
        do {                                                   \
            std::fprintf(stderr, "[imageplugin][error] ");     \
            std::fprintf(stderr, __VA_ARGS__);                 \
            std::fputc('\n', stderr);                          \
        } while (0)
#  endif
#endif

#endif // IVPLUGIN_LOG_H