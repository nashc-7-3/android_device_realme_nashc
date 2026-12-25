// SPDX-License-Identifier: Apache-2.0
// Run in a short-lived process before zygote. Only publish the new renderer
// after a real minigbm allocation, GPU render, and CPU readback succeed.
#define LOG_TAG "nashc-gpu"
#define EGL_EGLEXT_PROTOTYPES 1
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android-base/properties.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <log/log.h>
#include <private/android/AHardwareBufferHelpers.h>
#include <string.h>
#include <unistd.h>
#include <vndksupport/linker.h>

// This runs once. The process exit closes all driver objects on any failure.
#define REQUIRE(expr) do { if (!(expr)) { ALOGW("Using ANGLE after %s", #expr); return false; } } while (0)
#define ENTRY(handle, name) \
    auto name = reinterpret_cast<decltype(&::name)>(dlsym(handle, #name)); REQUIRE(name)
#define EXT(name) \
    auto name = reinterpret_cast<decltype(&::name)>(eglGetProcAddress(#name)); REQUIRE(name)

static bool tryPanfrost() {
    constexpr int flags = RTLD_NOW | RTLD_LOCAL;
    void* egl = android_load_sphal_library("/vendor/lib64/egl/libEGL_panfrost.so", flags);
    REQUIRE(egl);
    void* gl = android_load_sphal_library("/vendor/lib64/egl/libGLESv2_panfrost.so", flags);
    REQUIRE(gl);
    REQUIRE(android_load_sphal_library("/vendor/lib64/egl/libGLESv1_CM_panfrost.so", flags));
    ENTRY(egl, eglGetDisplay);
    ENTRY(egl, eglInitialize);
    ENTRY(egl, eglChooseConfig);
    ENTRY(egl, eglCreateContext);
    ENTRY(egl, eglCreatePbufferSurface);
    ENTRY(egl, eglMakeCurrent);
    ENTRY(egl, eglGetProcAddress);
    ENTRY(gl, glGetString);
    ENTRY(gl, glGenTextures);
    ENTRY(gl, glBindTexture);
    ENTRY(gl, glGenFramebuffers);
    ENTRY(gl, glBindFramebuffer);
    ENTRY(gl, glFramebufferTexture2D);
    ENTRY(gl, glCheckFramebufferStatus);
    ENTRY(gl, glClearColor);
    ENTRY(gl, glClear);
    ENTRY(gl, glFinish);
    ENTRY(gl, glGetError);
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    REQUIRE(display != EGL_NO_DISPLAY && eglInitialize(display, nullptr, nullptr));
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_ES3_BIT_KHR, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                            EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig config{};
    EGLint count = 0;
    REQUIRE(eglChooseConfig(display, attrs, &config, 1, &count) && count == 1);
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    auto context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    REQUIRE(context != EGL_NO_CONTEXT);
    const EGLint size[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    auto surface = eglCreatePbufferSurface(display, config, size);
    REQUIRE(surface != EGL_NO_SURFACE && eglMakeCurrent(display, surface, surface, context));
    const auto* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    REQUIRE(renderer && strcasestr(renderer, "panfrost"));
    ALOGI("Testing %s", renderer);

    EXT(eglCreateImageKHR);
    EXT(glEGLImageTargetTexture2DOES);
    AHardwareBuffer_Desc desc{};
    desc.width = 128;
    desc.height = 64;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                 AHARDWAREBUFFER_USAGE_CPU_READ_RARELY;
    AHardwareBuffer* buffer = nullptr;
    REQUIRE(AHardwareBuffer_allocate(&desc, &buffer) == 0);
    auto native = android::AHardwareBuffer_to_ANativeWindowBuffer(buffer);
    auto image = eglCreateImageKHR(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                   reinterpret_cast<EGLClientBuffer>(native), nullptr);
    REQUIRE(image != EGL_NO_IMAGE_KHR);
    GLuint texture, fb;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    REQUIRE(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    REQUIRE(glGetError() == GL_NO_ERROR);
    void* data = nullptr;
    REQUIRE(AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, -1, nullptr, &data) == 0);
    const uint8_t expected[] = {255, 0, 0, 255};
    bool matches = data && memcmp(data, expected, sizeof(expected)) == 0;
    int err = AHardwareBuffer_unlock(buffer, nullptr);
    AHardwareBuffer_release(buffer);
    REQUIRE(matches && !err);
    return true;
}

int main() {
    alarm(6);
    if (android::base::GetProperty("persist.graphics.egl", "") == "angle") return 0;
    if (access("/dev/dri/renderD128", R_OK | W_OK) == 0 && tryPanfrost()) {
        if (android::base::SetProperty("sys.nashc.egl", "panfrost")) {
            ALOGI("Panfrost passed minigbm readback");
            return 0;
        }
    }
    ALOGW("GPU probe did not pass, retaining ANGLE");
    return 0;
}
