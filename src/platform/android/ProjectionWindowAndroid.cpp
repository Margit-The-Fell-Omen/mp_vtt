#include "projection/ProjectionWindow.h"

#include "platform/GL.h"
#include "platform/android/AndroidStorage.h"

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <EGL/egl.h>
#include <jni.h>

#include <mutex>

namespace ab {

namespace {

struct SurfaceUpdate {
    ANativeWindow* window = nullptr;
    bool destroyed = false;
    unsigned long long generation = 0;
};

std::mutex g_surfaceMutex;
ANativeWindow* g_pendingWindow = nullptr;
bool g_destroyed = true;
unsigned long long g_surfaceGeneration = 0;

void publishSurface(ANativeWindow* window) {
    std::lock_guard<std::mutex> lock(g_surfaceMutex);
    if (g_pendingWindow) {
        ANativeWindow_release(g_pendingWindow);
    }
    g_pendingWindow = window;
    g_destroyed = false;
    ++g_surfaceGeneration;
}

void destroySurface() {
    std::lock_guard<std::mutex> lock(g_surfaceMutex);
    if (g_pendingWindow) {
        ANativeWindow_release(g_pendingWindow);
        g_pendingWindow = nullptr;
    }
    g_destroyed = true;
    ++g_surfaceGeneration;
}

SurfaceUpdate takeSurfaceUpdate(unsigned long long seenGeneration) {
    SurfaceUpdate update;
    std::lock_guard<std::mutex> lock(g_surfaceMutex);
    if (g_surfaceGeneration == seenGeneration) {
        return update;
    }
    update.generation = g_surfaceGeneration;
    update.destroyed = g_destroyed;
    if (g_pendingWindow) {
        update.window = g_pendingWindow;
        g_pendingWindow = nullptr;
    }
    return update;
}

void releasePendingSurface() {
    std::lock_guard<std::mutex> lock(g_surfaceMutex);
    if (g_pendingWindow) {
        ANativeWindow_release(g_pendingWindow);
        g_pendingWindow = nullptr;
    }
}

EGLDisplay asDisplay(void* value) {
    return static_cast<EGLDisplay>(value);
}

EGLContext asContext(void* value) {
    return static_cast<EGLContext>(value);
}

EGLSurface asSurface(void* value) {
    return static_cast<EGLSurface>(value);
}

ANativeWindow* asWindow(void* value) {
    return static_cast<ANativeWindow*>(value);
}

struct EglState {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface draw = EGL_NO_SURFACE;
    EGLSurface read = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
};

EglState saveEglState() {
    EglState state;
    state.display = eglGetCurrentDisplay();
    if (state.display == EGL_NO_DISPLAY) {
        return state;
    }
    state.draw = eglGetCurrentSurface(EGL_DRAW);
    state.read = eglGetCurrentSurface(EGL_READ);
    state.context = eglGetCurrentContext();
    return state;
}

void restoreEglState(const EglState& state) {
    if (state.display == EGL_NO_DISPLAY) {
        return;
    }
    if (state.context == EGL_NO_CONTEXT) {
        eglMakeCurrent(state.display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        return;
    }
    EGLSurface draw =
        state.draw != EGL_NO_SURFACE ? state.draw : state.read;
    EGLSurface read =
        state.read != EGL_NO_SURFACE ? state.read : state.draw;
    eglMakeCurrent(state.display, draw, read, state.context);
}

}  // namespace

extern "C" JNIEXPORT void JNICALL
Java_org_adventureboard_MainActivity_nativeProjectionSurfaceCreated(
    JNIEnv* env, jclass, jobject surface) {
    if (!surface) {
        return;
    }
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (!window) {
        return;
    }
    publishSurface(window);
}

extern "C" JNIEXPORT void JNICALL
Java_org_adventureboard_MainActivity_nativeProjectionSurfaceDestroyed(
    JNIEnv*, jclass) {
    destroySurface();
}

ProjectionWindow::~ProjectionWindow() {
    close();
}

bool ProjectionWindow::open(int monitorIndex) {
    (void)monitorIndex;
    if (m_open) {
        return true;
    }
    m_open = true;
    m_closeRequested = false;
    platform::androidSetProjectionEnabled(true);
    return true;
}

void ProjectionWindow::close() {
    if (!m_open) {
        releasePendingSurface();
        return;
    }

    m_open = false;
    platform::androidSetProjectionEnabled(false);
    releasePendingSurface();
    teardownProjection();
    m_image = nullptr;
    m_dirty = true;
    resetImageTransform();
}

bool ProjectionWindow::closeRequested() const {
    return m_closeRequested;
}

void ProjectionWindow::showImage(const std::shared_ptr<Image>& image) {
    if (m_image.get() == image.get() && !m_dirty) {
        return;
    }
    if (m_image.get() != image.get()) {
        resetImageTransform();
    }
    m_image = image;
    m_dirty = true;
}

void ProjectionWindow::clearImage() {
    m_image = nullptr;
    m_dirty = true;
    resetImageTransform();
}

void ProjectionWindow::rotateImage(int quarterTurns) {
    m_rotation = ((m_rotation + quarterTurns) % 4 + 4) % 4;
}

void ProjectionWindow::resetImageTransform() {
    m_rotation = 0;
    m_flipH = false;
    m_flipV = false;
}

void ProjectionWindow::teardownProjection() {
    EglState previous = saveEglState();

    EGLDisplay display = asDisplay(m_eglDisplay);
    EGLContext context = asContext(m_eglContext);
    EGLSurface surface = asSurface(m_eglSurface);

    if (display != EGL_NO_DISPLAY && context != EGL_NO_CONTEXT &&
        surface != EGL_NO_SURFACE) {
        if (eglMakeCurrent(display, surface, surface, context) == EGL_TRUE) {
            m_renderer.shutdown();
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                           EGL_NO_CONTEXT);
        }
    }
    if (display != EGL_NO_DISPLAY) {
        if (surface != EGL_NO_SURFACE) {
            eglDestroySurface(display, surface);
        }
        if (context != EGL_NO_CONTEXT) {
            eglDestroyContext(display, context);
        }
    }

    m_eglDisplay = nullptr;
    m_eglContext = nullptr;
    m_eglSurface = nullptr;
    if (m_nativeWindow) {
        ANativeWindow_release(asWindow(m_nativeWindow));
        m_nativeWindow = nullptr;
    }
    m_dirty = true;

    restoreEglState(previous);
}

bool ProjectionWindow::setupProjection(void* displayValue) {
    EGLDisplay display = asDisplay(displayValue);
    if (display == EGL_NO_DISPLAY || !m_nativeWindow) {
        return false;
    }

    const EGLint configAttrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configCount = 0;
    if (eglChooseConfig(display, configAttrs, &config, 1, &configCount) !=
            EGL_TRUE ||
        configCount == 0) {
        return false;
    }

    const EGLint contextAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext context =
        eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttrs);
    if (context == EGL_NO_CONTEXT) {
        return false;
    }

    EGLint nativeFormat = 0;
    if (eglGetConfigAttrib(display, config, EGL_NATIVE_VISUAL_ID,
                           &nativeFormat) == EGL_TRUE) {
        ANativeWindow_setBuffersGeometry(asWindow(m_nativeWindow), 0, 0,
                                         nativeFormat);
    }

    EGLSurface surface = eglCreateWindowSurface(
        display, config,
        reinterpret_cast<EGLNativeWindowType>(asWindow(m_nativeWindow)),
        nullptr);
    if (surface == EGL_NO_SURFACE) {
        eglDestroyContext(display, context);
        return false;
    }

    if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE) {
        eglDestroySurface(display, surface);
        eglDestroyContext(display, context);
        return false;
    }

    m_eglDisplay = display;
    m_eglContext = context;
    m_eglSurface = surface;

    if (!m_renderer.initialize()) {
        m_renderer.shutdown();
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        eglDestroySurface(display, surface);
        eglDestroyContext(display, context);
        m_eglDisplay = nullptr;
        m_eglContext = nullptr;
        m_eglSurface = nullptr;
        return false;
    }

    eglSwapInterval(display, 1);
    m_dirty = true;
    return true;
}

void ProjectionWindow::processSurfaceUpdates() {
    SurfaceUpdate update = takeSurfaceUpdate(m_surfaceGeneration);
    if (update.generation == m_surfaceGeneration) {
        return;
    }
    m_surfaceGeneration = update.generation;

    if (!m_open) {
        if (update.window) {
            ANativeWindow_release(update.window);
        }
        teardownProjection();
        return;
    }

    if (update.window) {
        teardownProjection();
        m_nativeWindow = update.window;
        if (!setupProjection(eglGetCurrentDisplay())) {
            teardownProjection();
        }
    } else if (update.destroyed) {
        teardownProjection();
    }
}

void ProjectionWindow::render() {
    EglState previous = saveEglState();
    processSurfaceUpdates();

    if (!m_open || !m_eglSurface || !m_renderer.isInitialized()) {
        restoreEglState(previous);
        return;
    }

    EGLDisplay display = asDisplay(m_eglDisplay);
    EGLSurface surface = asSurface(m_eglSurface);
    EGLContext context = asContext(m_eglContext);

    if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE) {
        restoreEglState(previous);
        return;
    }

    EGLint width = 0;
    EGLint height = 0;
    eglQuerySurface(display, surface, EGL_WIDTH, &width);
    eglQuerySurface(display, surface, EGL_HEIGHT, &height);
    if (width > 0 && height > 0) {
        m_renderer.render(width, height, m_image.get(), m_blackout, m_rotation,
                          m_flipH, m_flipV, m_dirty);
        m_dirty = false;
        eglSwapBuffers(display, surface);
    }

    restoreEglState(previous);
}

}  // namespace ab
