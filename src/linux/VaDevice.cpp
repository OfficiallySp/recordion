#include "linux/VaDevice.h"

#include "core/Log.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <unistd.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>

namespace rec {
namespace {

uint32_t vaFourccFromDrm(uint32_t drm) {
    switch (drm) {
    case DRM_FORMAT_XRGB8888: return VA_FOURCC_BGRX;
    case DRM_FORMAT_ARGB8888: return VA_FOURCC_BGRA;
    case DRM_FORMAT_XBGR8888: return VA_FOURCC_RGBX;
    case DRM_FORMAT_ABGR8888: return VA_FOURCC_RGBA;
    case DRM_FORMAT_XRGB2101010: return VA_FOURCC_X2R10G10B10;
    case DRM_FORMAT_XBGR2101010: return VA_FOURCC_X2B10G10R10;
    default: return 0;
    }
}

uint32_t vaRtFormatFromDrm(uint32_t drm) {
    return drm == DRM_FORMAT_XRGB2101010 || drm == DRM_FORMAT_XBGR2101010 ? VA_RT_FORMAT_RGB32_10 : VA_RT_FORMAT_RGB32;
}

std::vector<VAProfile> encodeProfiles(VADisplay display) {
    std::vector<VAProfile> profiles(static_cast<size_t>(vaMaxNumProfiles(display)));
    int count = 0;
    if (vaQueryConfigProfiles(display, profiles.data(), &count) != VA_STATUS_SUCCESS) return {};
    profiles.resize(static_cast<size_t>(count));
    std::vector<VAProfile> out;
    std::vector<VAEntrypoint> entrypoints(static_cast<size_t>(vaMaxNumEntrypoints(display)));
    for (VAProfile p : profiles) {
        int n = 0;
        if (vaQueryConfigEntrypoints(display, p, entrypoints.data(), &n) != VA_STATUS_SUCCESS) continue;
        for (int i = 0; i < n; ++i)
            if (entrypoints[static_cast<size_t>(i)] == VAEntrypointEncSlice ||
                entrypoints[static_cast<size_t>(i)] == VAEntrypointEncSliceLP)
                out.push_back(p);
    }
    return out;
}

} // namespace

std::string vaErrorText(VAStatus status) { return std::format("VA-API error {} ({})", status, vaErrorStr(status)); }

std::expected<std::unique_ptr<VaDevice>, std::string> VaDevice::open(const std::string& renderNode) {
    std::vector<std::string> candidates;
    if (!renderNode.empty()) {
        candidates.push_back(renderNode);
    } else if (const char* env = std::getenv("RECORDION_RENDER_NODE"); env && *env) {
        candidates.emplace_back(env);
    } else {
        for (int i = 128; i < 192; ++i) candidates.push_back(std::format("/dev/dri/renderD{}", i));
    }

    std::string lastError = "no DRM render node found (is /dev/dri accessible?)";
    for (const auto& node : candidates) {
        const int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        VADisplay display = vaGetDisplayDRM(fd);
        if (!display) {
            ::close(fd);
            continue;
        }
        vaSetInfoCallback(display, nullptr, nullptr); // libva's chatter goes nowhere
        int major = 0, minor = 0;
        if (vaInitialize(display, &major, &minor) != VA_STATUS_SUCCESS) {
            lastError = std::format("{}: no VA-API driver", node);
            vaTerminate(display);
            ::close(fd);
            continue;
        }
        auto dev = std::unique_ptr<VaDevice>(new VaDevice());
        dev->fd_ = fd;
        dev->display_ = display;
        dev->node_ = node;
        if (const char* vendor = vaQueryVendorString(display)) dev->driver_ = vendor;
        dev->encodeProfiles_ = encodeProfiles(display);
        if (dev->encodeProfiles_.empty()) {
            lastError = std::format("{} ({}) can't encode video", node, dev->driver_);
            continue; // the destructor releases it
        }
        log::info("gpu: {} - {} (VA-API {}.{})", node, dev->driver_, major, minor);
        return dev;
    }
    return std::unexpected(lastError);
}

VaDevice::~VaDevice() {
    if (display_) vaTerminate(display_);
    if (fd_ >= 0) ::close(fd_);
}

bool VaDevice::canEncode(VAProfile profile) const {
    return std::ranges::find(encodeProfiles_, profile) != encodeProfiles_.end();
}

std::vector<uint64_t> VaDevice::importModifiers(uint32_t drmFourcc) const {
    // EGL and VA-API import through the same kernel driver, so what EGL can sample, VA can read.
    std::vector<uint64_t> out;
    gbm_device* gbm = gbm_create_device(fd_);
    if (!gbm) return out;
    auto getPlatformDisplay =
        reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    EGLDisplay egl = getPlatformDisplay ? getPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, nullptr) : EGL_NO_DISPLAY;
    if (egl != EGL_NO_DISPLAY && eglInitialize(egl, nullptr, nullptr)) {
        auto query = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
            eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
        const char* extensions = eglQueryString(egl, EGL_EXTENSIONS);
        EGLint count = 0;
        if (query && extensions && std::strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers") &&
            query(egl, static_cast<EGLint>(drmFourcc), 0, nullptr, nullptr, &count) && count > 0) {
            std::vector<EGLuint64KHR> mods(static_cast<size_t>(count));
            std::vector<EGLBoolean> externalOnly(static_cast<size_t>(count));
            if (query(egl, static_cast<EGLint>(drmFourcc), count, mods.data(), externalOnly.data(), &count)) {
                for (EGLint i = 0; i < count; ++i)
                    if (!externalOnly[static_cast<size_t>(i)]) out.push_back(mods[static_cast<size_t>(i)]);
            }
        }
        eglTerminate(egl);
    }
    gbm_device_destroy(gbm);
    return out;
}

VASurfaceID VaDevice::importDmaBuf(const DmaBufImage& image) const {
    const uint32_t fourcc = vaFourccFromDrm(image.drmFourcc);
    if (!fourcc || image.planes.empty() || image.planes.size() > 4) return VA_INVALID_SURFACE;

    VADRMPRIMESurfaceDescriptor desc{};
    desc.fourcc = fourcc;
    desc.width = image.width;
    desc.height = image.height;
    desc.num_layers = 1;
    desc.layers[0].drm_format = image.drmFourcc;
    desc.layers[0].num_planes = static_cast<uint32_t>(image.planes.size());
    for (size_t i = 0; i < image.planes.size(); ++i) {
        const auto& plane = image.planes[i];
        // Planes of one image usually share a buffer: one object per distinct fd.
        uint32_t object = desc.num_objects;
        for (uint32_t o = 0; o < desc.num_objects; ++o)
            if (desc.objects[o].fd == plane.fd) object = o;
        if (object == desc.num_objects) {
            const off_t size = lseek(plane.fd, 0, SEEK_END);
            desc.objects[object].fd = plane.fd;
            desc.objects[object].size = size > 0 ? static_cast<uint32_t>(size) : 0;
            desc.objects[object].drm_format_modifier = image.modifier;
            ++desc.num_objects;
        }
        desc.layers[0].object_index[i] = object;
        desc.layers[0].offset[i] = plane.offset;
        desc.layers[0].pitch[i] = plane.stride;
    }

    VASurfaceAttrib attrs[2]{};
    attrs[0].type = VASurfaceAttribMemoryType;
    attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[0].value.type = VAGenericValueTypeInteger;
    attrs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attrs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[1].value.type = VAGenericValueTypePointer;
    attrs[1].value.value.p = &desc;
    VASurfaceID surface = VA_INVALID_SURFACE;
    const VAStatus st = vaCreateSurfaces(display_, vaRtFormatFromDrm(image.drmFourcc), image.width, image.height,
                                         &surface, 1, attrs, 2);
    if (st != VA_STATUS_SUCCESS) {
        log::warn("gpu: importing a {}x{} frame (modifier 0x{:x}) failed: {}", image.width, image.height,
                  image.modifier, vaErrorText(st));
        return VA_INVALID_SURFACE;
    }
    return surface;
}

VASurfaceID VaDevice::createRgbSurface(Size size) const {
    VASurfaceAttrib attr{};
    attr.type = VASurfaceAttribPixelFormat;
    attr.flags = VA_SURFACE_ATTRIB_SETTABLE;
    attr.value.type = VAGenericValueTypeInteger;
    attr.value.value.i = static_cast<int>(VA_FOURCC_BGRX);
    VASurfaceID surface = VA_INVALID_SURFACE;
    const VAStatus st = vaCreateSurfaces(display_, VA_RT_FORMAT_RGB32, size.width, size.height, &surface, 1, &attr, 1);
    if (st != VA_STATUS_SUCCESS) {
        log::error("gpu: cannot create a {}x{} RGB surface: {}", size.width, size.height, vaErrorText(st));
        return VA_INVALID_SURFACE;
    }
    return surface;
}

bool VaDevice::upload(VASurfaceID surface, Size size, const uint8_t* bgrx, uint32_t stride) const {
    VAImageFormat format{};
    format.fourcc = VA_FOURCC_BGRX;
    format.byte_order = VA_LSB_FIRST;
    format.bits_per_pixel = 32;
    format.depth = 24;
    format.red_mask = 0x00ff0000;
    format.green_mask = 0x0000ff00;
    format.blue_mask = 0x000000ff;
    VAImage image{};
    if (vaCreateImage(display_, &format, static_cast<int>(size.width), static_cast<int>(size.height), &image) !=
        VA_STATUS_SUCCESS)
        return false;
    void* mapped = nullptr;
    bool ok = vaMapBuffer(display_, image.buf, &mapped) == VA_STATUS_SUCCESS;
    if (ok) {
        auto* dst = static_cast<uint8_t*>(mapped) + image.offsets[0];
        for (uint32_t y = 0; y < size.height; ++y)
            std::memcpy(dst + size_t{y} * image.pitches[0], bgrx + size_t{y} * stride, size_t{size.width} * 4);
        vaUnmapBuffer(display_, image.buf);
        ok = vaPutImage(display_, surface, image.image_id, 0, 0, size.width, size.height, 0, 0, size.width,
                        size.height) == VA_STATUS_SUCCESS;
    }
    vaDestroyImage(display_, image.image_id);
    return ok;
}

void VaDevice::destroySurface(VASurfaceID surface) const {
    if (surface != VA_INVALID_SURFACE) vaDestroySurfaces(display_, &surface, 1);
}

bool VaConverter::init(const VaDevice& device, Size output) {
    reset();
    display_ = device.display();
    output_ = output;
    VAStatus st = vaCreateConfig(display_, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &config_);
    if (st == VA_STATUS_SUCCESS)
        st = vaCreateContext(display_, config_, static_cast<int>(output.width), static_cast<int>(output.height),
                             VA_PROGRESSIVE, nullptr, 0, &context_);
    if (st != VA_STATUS_SUCCESS) {
        log::error("convert: no VA-API video processor: {}", vaErrorText(st));
        reset();
        return false;
    }
    return true;
}

void VaConverter::reset() {
    if (context_ != VA_INVALID_ID) vaDestroyContext(display_, context_);
    if (config_ != VA_INVALID_ID) vaDestroyConfig(display_, config_);
    context_ = VA_INVALID_ID;
    config_ = VA_INVALID_ID;
}

bool VaConverter::convert(VASurfaceID input, Size content, VASurfaceID output) {
    if (!ready() || content.width == 0 || content.height == 0) return false;
    // Fit, preserving aspect, centred on black (only differs from the full frame when the content's
    // shape changed without the encoder being reconfigured).
    uint32_t w = output_.width, h = output_.height;
    if (uint64_t{content.width} * output_.height > uint64_t{content.height} * output_.width)
        h = static_cast<uint32_t>(uint64_t{content.height} * output_.width / content.width) & ~1u;
    else
        w = static_cast<uint32_t>(uint64_t{content.width} * output_.height / content.height) & ~1u;
    const VARectangle src{0, 0, static_cast<uint16_t>(content.width), static_cast<uint16_t>(content.height)};
    const VARectangle dst{static_cast<int16_t>((output_.width - w) / 2), static_cast<int16_t>((output_.height - h) / 2),
                          static_cast<uint16_t>(w), static_cast<uint16_t>(h)};

    VAProcPipelineParameterBuffer p{};
    p.surface = input;
    p.surface_region = &src;
    p.output_region = &dst;
    p.output_background_color = 0xff000000;
    p.filter_flags = (w == content.width && h == content.height) ? VA_FILTER_SCALING_DEFAULT : VA_FILTER_SCALING_HQ;
    p.surface_color_standard = VAProcColorStandardBT709; // sRGB primaries; full range RGB in
    p.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    p.output_color_standard = VAProcColorStandardBT709;
    p.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    p.output_color_properties.colour_primaries = 1; // BT.709
    p.output_color_properties.transfer_characteristics = 1;
    p.output_color_properties.matrix_coefficients = 1;

    VABufferID buffer = VA_INVALID_ID;
    VAStatus st = vaCreateBuffer(display_, context_, VAProcPipelineParameterBufferType, sizeof(p), 1, &p, &buffer);
    if (st == VA_STATUS_SUCCESS) st = vaBeginPicture(display_, context_, output);
    if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(display_, context_, &buffer, 1);
    if (st == VA_STATUS_SUCCESS) st = vaEndPicture(display_, context_);
    if (buffer != VA_INVALID_ID) vaDestroyBuffer(display_, buffer);
    if (st != VA_STATUS_SUCCESS) {
        log::error("convert: {}", vaErrorText(st));
        return false;
    }
    return true;
}

} // namespace rec
