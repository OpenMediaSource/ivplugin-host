#ifndef IMAGEVIEW_PLUGIN_FORMAT_H
#define IMAGEVIEW_PLUGIN_FORMAT_H

// Wire-vocabulary helpers for the format-convert op.
//
// This header only speaks IVP_FORMAT_*: runtime/ is built as its own static
// library (imageplugin_runtime) whose include path does not contain
// ImageViewLib. The ImageViewer-side mapping from Format::ImgFormat to
// IVP_FORMAT_* lives in its image_job.cpp (ToIvpFormat), and both sides agree on
// the rules below, which mirror ImageGL::GlFormatConvertSupported().

#include <cstdint>

#include "imageplugin/types.h"

namespace Application
{
    namespace Plugins
    {
        // Source formats that have a conv shader in imagegl_plugin
        // (glformattrans.cpp selectShaderName). Writable targets are RGBA8/RGB8,
        // plus the YUV encoders when the source is RGBA8/RGB8.
        inline bool IsIvpConvertSource(uint32_t format)
        {
            switch (format)
            {
            case IVP_FORMAT_RGBA8:
            case IVP_FORMAT_RGB8:
            case IVP_FORMAT_BGRA8:
            case IVP_FORMAT_BGR8:
            case IVP_FORMAT_GRAY8:
            case IVP_FORMAT_GRAY16:
            case IVP_FORMAT_YUY2:
            case IVP_FORMAT_NV12:
            case IVP_FORMAT_NV21:
            case IVP_FORMAT_I420:
            case IVP_FORMAT_P010:
                return true;
            default:
                return false;
            }
        }

        inline bool IvpFormatConvertSupported(uint32_t src, uint32_t dst)
        {
            if (!IsIvpConvertSource(src))
                return false;
            if (dst == IVP_FORMAT_RGBA8 || dst == IVP_FORMAT_RGB8)
                return true;
            const bool rgbSource =
                src == IVP_FORMAT_RGBA8 || src == IVP_FORMAT_RGB8;
            return rgbSource && (dst == IVP_FORMAT_NV12 ||
                dst == IVP_FORMAT_P010 || dst == IVP_FORMAT_YUY2);
        }

        // 4:2:0 layouts derive the chroma plane as w/2 x h/2, so odd dimensions
        // shear the last column/row. YUY2 only constrains the width.
        inline bool IvpFormatNeedsEvenDims(uint32_t format)
        {
            return format == IVP_FORMAT_NV12 || format == IVP_FORMAT_NV21 ||
                format == IVP_FORMAT_I420 || format == IVP_FORMAT_P010;
        }

        // Rejects the size combinations the plugin would otherwise fail on with
        // a buffer overrun or a sheared image (its output size helper returns 0
        // for these).
        inline bool IvpFormatDimOk(uint32_t src, uint32_t dst, int width,
            int height)
        {
            if (width <= 0 || height <= 0)
                return false;
            const bool even = IvpFormatNeedsEvenDims(src) ||
                IvpFormatNeedsEvenDims(dst);
            if (even && ((width & 1) != 0 || (height & 1) != 0))
                return false;
            if (dst == IVP_FORMAT_YUY2 && (width & 1) != 0)
                return false;
            if (src == IVP_FORMAT_YUY2 && (width & 1) != 0)
                return false;
            return true;
        }

        // Components per pixel as the wire descriptor reports them. Diagnostic
        // only: desc.size stays the authoritative byte count.
        inline int IvpChannelsForFormat(uint32_t format)
        {
            switch (format)
            {
            case IVP_FORMAT_RGBA8:
            case IVP_FORMAT_BGRA8:
                return 4;
            case IVP_FORMAT_RGB8:
            case IVP_FORMAT_BGR8:
            case IVP_FORMAT_RGB10LE:
                return 3;
            case IVP_FORMAT_GRAY8:
            case IVP_FORMAT_GRAY16:
                return 1;
            case IVP_FORMAT_NV12:
            case IVP_FORMAT_NV21:
            case IVP_FORMAT_P010:
                return 2;
            default:
                return 0;
            }
        }
    } // namespace Plugins
} // namespace Application

#endif // IMAGEVIEW_PLUGIN_FORMAT_H
