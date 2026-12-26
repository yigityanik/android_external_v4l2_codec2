#ifndef ANDROID_V4L2_CODEC2_COMMON_GPU_FORMAT_CONVERTER_H
#define ANDROID_V4L2_CODEC2_COMMON_GPU_FORMAT_CONVERTER_H

#include <cutils/native_handle.h>

#include <memory>

namespace android {

class GpuFormatConverter {
public:
    static std::unique_ptr<GpuFormatConverter> create();
    ~GpuFormatConverter();

    bool convertRGBAToNV12(const native_handle_t* src, const native_handle_t* dst, int width,
                           int height);

private:
    GpuFormatConverter();
    bool convert(const native_handle_t* src, int yFd, uint32_t yOffset, uint32_t yStride, int uvFd,
                 uint32_t uvOffset, uint32_t uvStride, int width, int height);
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

}

#endif
